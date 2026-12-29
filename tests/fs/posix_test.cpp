#include <tau/shora/fs/shora_fs.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
namespace
{
using mode = shora_fs::mode;
using target = shora_fs::seek_target;
constexpr auto page = 4_KiB;

void ranges(unsigned version)
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 10);
    byte_buffer expected(6 * page, 37);
    std::uint64_t available = 0;
    const std::string name(255, 'a');
    {
        stripe_array array(rig.metadata.create(), rig.devices, 7, 4096);
        array.create_volume("files", 6);
        shora_fs fs(array, "files", mode::format, 0, version);
        const auto before = fs.stats();
        const auto file = fs.create("short").ino;
        check(before.free_files && fs.stats().free_files + 1 == before.free_files, "one short inode");
        const auto dir = fs.mkdir("dir").ino;
        const auto child = fs.mkdir(name, dir).ino;
        const auto other = fs.create("other", child).ino;
        rejects([&] { fs.create(std::string(256, 'x')); });
        rejects([&] { fs.exchange(dir, child); });
        rejects([&] { fs.exchange(other, dir); });
        rejects([&] { fs.seek(dir, 0, target::hole); });
        check(!fs.seek(file, 0, target::hole) && !fs.seek(file, 0, target::data), "empty file");
        fs.truncate(file, INT64_MAX);
        check(fs.seek(file, 0, target::hole) == 0 && !fs.seek(file, 1, target::data), "all holes");
        fs.write(file, INT64_MAX - 1, byte_buffer{9});
        check(
            fs.seek(file, 0, target::data) == std::uint64_t{INT64_MAX} + 1 - page
                && fs.seek(file, INT64_MAX - 1, target::hole) == INT64_MAX,
            "last addressable page"
        );
        rejects([&] { fs.write(file, INT64_MAX, byte_buffer{1}); });
        rejects([&] { fs.punch_hole(file, INT64_MAX, 1); });
        rejects([&] { fs.zero_range(file, 1, UINT64_MAX, false); });
        fs.punch_hole(file, 0, INT64_MAX);
        check(!fs.stat(file)->allocated && !fs.seek(file, 0, target::data), "large sparse punch");
        fs.truncate_zero(file);
        fs.write(file, 0, expected);
        fs.write(file, page, byte_buffer(page, 37));
        fs.cache_file(file, shora_fs::selection::pin);
        check(fs.seek(file, 3, target::hole) == expected.size(), "adjacent extents");
        if (version == 3)
        {
            fs.set_attributes(file, {{}, {}, 06755, -1, -2});
        }
        fs.punch_hole(file, page - 5, 3 * page + 17);
        std::fill(expected.begin() + page - 5, expected.begin() + 4 * page + 12, 0);
        check(
            fs.read(file, 0, expected.size()) == expected && fs.stat(file)->allocated == 3 * page
                && fs.seek(file, page, target::data) == 4 * page && fs.seek(file, page, target::hole) == page
                && !fs.cache_stats().pinned_bytes,
            "both edges, full-page space and cached read"
        );
        if (version == 3)
        {
            const auto a = fs.stat(file)->attrs;
            check(a.mode == 0755 && a.atime_ns == -1 && a.mtime_ns > 0, "punch attributes");
        }
        fs.punch_hole(file, page, 19);
        fs.punch_hole(file, 10 * page, page);
        fs.punch_hole(file, 8, 5);
        std::fill(expected.begin() + 8, expected.begin() + 13, 0);
        fs.punch_hole(file, 5 * page + 9, 8 * page);
        std::fill(expected.begin() + 5 * page + 9, expected.end(), 0);
        check(fs.read(file, 0, 7 * page) == expected, "same-page punch, hole and past EOF");
        check(!fs.seek(file, 6 * page, target::hole) && !fs.seek(file, 6 * page, target::data), "at EOF");

        rejects([&] { fs.zero_range(file, 6 * page, 1, true); });
        rejects([&] { fs.zero_range(file, 0, 0, false); });
        rejects([&] { fs.zero_range(file, 0, 8_MiB + 1, false); });
        fs.zero_range(file, 2 * page, page, true);
        check(fs.stat(file)->allocated == 4 * page && fs.seek(file, page, target::data) == 2 * page, "allocated zeros");
        fs.zero_range(other, 13, page, false);
        check(fs.read(other, 0, 2 * page) == byte_buffer(page + 13), "zero extension");
        rejects([&] { fs.copy_range(file, 0, file, page - 1, page); });
        rejects([&] { fs.copy_range(file, 0, other, INT64_MAX, 1); });
        check(fs.copy_range(file, 6 * page, other, 0, 1) == 0, "copy at EOF");
        check(fs.copy_range(file, 4 * page, other, 0, 4 * page) == 2 * page, "copy clipped at EOF");
        check(fs.copy_range(file, 0, file, page, page) == page, "same-file disjoint copy");
        std::copy_n(expected.begin(), page, expected.begin() + page);
        check(fs.read(file, 0, expected.size()) == expected, "copy across partial mapping");

        fs.open_directory(dir, 1);
        fs.exchange(file, child);
        std::vector<shora_fs::directory_entry> entries;
        fs.read_directory(dir, 1, 2, entries);
        check(entries.size() == 1 && entries[0].ino == child, "old directory cookie after exchange");
        fs.close_directory(dir, 1);
        check(fs.lookup("short")->ino == child && fs.lookup(name, dir)->ino == file, "exchange parents");
        fs.sync();
        available = fs.stats().free_files;
    }
    rig.restart({1});
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    for (auto access : {mode::check, mode::bounded_check})
    {
        if (version == 2 && access == mode::bounded_check)
        {
            continue;
        }
        shora_fs fs(array, "files", access);
        const auto file = fs.lookup(name, fs.lookup("dir")->ino)->ino;
        const auto other = fs.lookup("other", fs.lookup("short")->ino)->ino;
        check(fs.stats().free_files == available, "inode estimate after restart");
        check(fs.read(file, 0, expected.size()) == expected, "synced exchanged contents");
        check(fs.read(other, 0, 2 * page) == byte_buffer(expected.begin() + 4 * page, expected.end()), "copy survived");
        check(fs.seek(file, 3 * page, target::data) == 4 * page, "cold seek");
        rejects([&] { fs.punch_hole(file, 0, 1); });
        rejects([&] { fs.zero_range(file, 0, 1, true); });
        rejects([&] { fs.copy_range(file, 0, other, 0, 1); });
        rejects([&] { fs.exchange(file, other); });
    }
}

void buffered_ranges()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 12);
    stripe_array array(rig.metadata.create(), rig.devices, 9, 4096);
    array.create_volume("files", 8);
    shora_fs fs(array, "files", mode::format, 0, 3);
    auto scratch = std::make_shared<media_image>("scratch", 32_KiB);
    fs.enable_staging(std::make_shared<memory_device>(scratch, std::make_shared<simulation_scheduler>()));
    fs.enable_append_batching();
    const auto a = fs.create("a").ino;
    const auto b = fs.create("b").ino;
    fs.truncate(a, 4 * page);
    fs.write(a, page + 1, byte_buffer{7});
    fs.write(b, 0, byte_buffer(128_KiB, 8));
    fs.exchange(a, b);
    check(
        fs.seek(a, 0, target::data) == page && fs.seek(a, page, target::hole) == 2 * page
            && fs.seek(b, 2, target::hole) == 128_KiB && fs.seek(b, 0, target::data) == 0
            && fs.staging_stats().dirty == page && !fs.work_counters().append_batches,
        "seek and exchange see dirty holes and appends without publication"
    );
    check(fs.copy_range(a, page, b, 0, 2) == 2 && fs.read(b, 0, 3) == byte_buffer({0, 7, 8}), "copy pending data");
    fs.write(b, page, byte_buffer(page, 99));
    fs.punch_hole(b, page - 1, page + 2);
    fs.sync();
    check(fs.read(b, page - 1, page + 2) == byte_buffer(page + 2), "late drain resurrected punched bytes");
}

void interrupted_ranges()
{
    native_rig base({raid_layout::mirror, 2}, 4096, 6);
    const byte_buffer old(4 * page, 42);
    auto punched = old;
    std::fill(punched.begin() + 11, punched.end() - 7, 0);
    {
        stripe_array array(base.metadata.create(), base.devices, 4, 4096);
        array.create_volume("files", 3);
        shora_fs fs(array, "files", mode::format, 0, 3);
        fs.write(fs.create("a").ino, 0, old);
        fs.set_attributes(2, {{}, {}, 06755, {}, {}});
        fs.create("b");
        fs.sync();
        array.checkpoint();
    }
    const auto edit = [](native_rig& rig, unsigned& ack, std::optional<fault_plan> fault)
    {
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        shora_fs fs(array, "files", mode::mount);
        auto& scheduler = *rig.metadata.scheduler;
        const auto start = scheduler.events;
        if (fault)
        {
            fault->event += start;
            scheduler.plan = fault;
        }
        fs.punch_hole(2, 11, 4 * page - 18);
        fs.sync();
        ack = 1;
        fs.exchange(2, 3);
        fs.sync();
        ack = 2;
        fs.copy_range(2, 0, 3, 0, 4 * page);
        fs.sync();
        return scheduler.events - start;
    };
    native_rig control(base);
    unsigned ack = 0;
    const auto events = edit(control, ack, {});
    check(events && ack == 2, "range barriers");
    for (std::size_t site = 0; site < events; ++site)
    {
        native_rig live(base);
        ack = 0;
        bool fired = false;
        try
        {
            edit(live, ack, fault_plan{site, fault_kind::torn, 128});
        }
        catch (const power_cut_event&)
        {
            fired = true;
        }
        check(fired, "missing range cut");
        auto cut = live.fork(power_cut_policy::random_subset, site + 1);
        stripe_array array(checkpoint_store::assemble(cut.metadata.devices, false), cut.devices);
        shora_fs fs(array, "files", mode::check);
        const auto data = fs.read(2, 0, old.size());
        const auto bits = fs.stat(2)->attrs.mode;
        check((data == punched && bits == 0755) || (!ack && data == old && bits == 06755), "partial punch or mode");
        const auto a = fs.lookup("a").value().ino;
        const auto b = fs.lookup("b").value().ino;
        check((a == 3 && b == 2 && data == punched) || (ack < 2 && a == 2 && b == 3), "partial exchange");
        const auto copy = fs.read(3, 0, old.size());
        check(copy.empty() || (a == 3 && copy == punched), "partial copy");
    }
}
} // namespace

void shorafs_posix_tests()
{
    ranges(2);
    ranges(3);
    interrupted_ranges();
    if (!per_request_durability)
    {
        buffered_ranges();
    }
}
} // namespace tau::shora::test
