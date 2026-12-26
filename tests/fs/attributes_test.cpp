#include <tau/shora/fs/shora_fs.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <algorithm>

namespace tau::shora::test
{
namespace
{
using mode = shora_fs::mode;
using attrs = shora_fs::attributes;
using change = shora_fs::attribute_change;

void lifecycle()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 9);
    const std::string name(255, 'x');
    std::map<std::uint64_t, attrs> saved;
    {
        stripe_array array(rig.metadata.create(), rig.devices, 6, 4096);
        array.create_volume("files", 6);
        shora_fs fs(array, "files", mode::format, 0, 3);
        const auto root = fs.stat(1)->attrs;
        check(root.uid == geteuid() && root.gid == getegid() && root.mode == 0700, "mkfs owner");
        fs.set_attributes(1, change{11, 12, 02750, -1, -2});
        const auto a = fs.mkdir("source", 1, attrs{13, 14, 02770}).ino;
        const auto b = fs.mkdir("target", 1, attrs{15, 16, 0710}).ino;
        const auto f = fs.create(name, a, attrs{17, 18, 06750}).ino;
        auto info = fs.stat(f)->attrs;
        check(
            info.uid == 17 && info.gid == 18 && info.mode == 06750 && info.atime_ns > 0
                && info.atime_ns == info.mtime_ns && info.mtime_ns == info.ctime_ns,
            "file creation attributes"
        );
        check(
            fs.stat(1)->attrs.mtime_ns > 0 && fs.stat(1)->attrs.atime_ns == -1 && fs.stat(1)->attrs.mode == 02750,
            "root namespace update"
        );
        rejects([&] { fs.set_attributes(f, change{{}, {}, 010000, {}, {}}); });
        rejects([&] { fs.set_attributes(f, change{UINT32_MAX, {}, {}, {}, {}}); });
        rejects([&] { fs.set_attributes(f, change{{}, {}, {}, {}, {}, UINT64_MAX}); });
        rejects([&] { fs.set_attributes(a, change{{}, {}, {}, {}, {}, 0}); });
        rejects([&] { fs.create("bad", b, attrs{1, UINT32_MAX, 0640}); });
        check(fs.stat(f)->attrs == info && !fs.lookup("bad", b), "rejected changes leave inode intact");
        fs.write(f, 0, byte_buffer(4096, 1));
        check(fs.stat(f)->attrs.mode == 0750, "written inode lost privilege bits");
        const auto other = fs.create("other").ino;
        fs.write(other, 0, byte_buffer(4096, 2));
        fs.write(other, 0, byte_buffer(4096, 3));
        fs.set_attributes(f, change{{}, {}, 06711, -3, -4});
        fs.set_attributes(f, change{19, 20, {}, {}, {}});
        info = fs.stat(f)->attrs;
        check(info.uid == 19 && info.gid == 20 && info.mode == 0711 && info.mtime_ns == -4, "chown clears setid");
        fs.touch_access(f);
        const auto accessed = fs.stat(f)->attrs;
        check(accessed.atime_ns > 0 && accessed.ctime_ns == info.ctime_ns && accessed.mtime_ns == -4, "relatime");
        fs.set_attributes(f, change{{}, {}, {}, INT64_MAX, INT64_MIN});
        fs.touch_access(f);
        info = fs.stat(f)->attrs;
        check(info.atime_ns == INT64_MAX && info.mtime_ns == INT64_MIN, "future access time retained");
        check(fs.collect() && fs.stats().relocated, "GC relocated live extents");
        check(fs.stat(f)->attrs == info && fs.read(f, 0, 1) == byte_buffer{1}, "GC must preserve attributes");
        fs.truncate(f, 1024);
        check(fs.stat(f)->attrs.mtime_ns > 0 && fs.stat(f)->attrs.atime_ns == INT64_MAX, "truncate times");
        fs.create("victim", b);
        fs.set_attributes(a, change{{}, {}, {}, -1, -2});
        fs.set_attributes(b, change{{}, {}, {}, -1, -2});
        fs.set_attributes(f, change{{}, {}, {}, INT64_MIN, INT64_MAX});
        fs.rename(name, "victim", a, b);
        check(
            fs.lookup("victim", b)->ino == f && fs.stat(a)->attrs.mtime_ns > 0 && fs.stat(b)->attrs.mtime_ns > 0,
            "replacement stamps both parents"
        );
        fs.rename("victim", name, b, b);
        check(
            fs.lookup(name, b)->attrs.mtime_ns == INT64_MAX && fs.lookup(name, b)->attrs.atime_ns == INT64_MIN,
            "rename preserves signed times"
        );
        // The successor of an older file can also be its parent. Unlink
        // then rewrites this inode's chain link and timestamp in one edit.
        fs.create("older");
        const auto newer = fs.mkdir("newer").ino;
        fs.rename("older", "child", 1, newer);
        fs.set_attributes(newer, change{{}, {}, {}, -1, -2});
        fs.unlink("child", newer);
        check(fs.stat(newer)->attrs.mtime_ns > 0 && fs.list(newer).empty(), "unlink updates successor parent");
        for (const auto ino : {std::uint64_t{1}, a, b, f, other, newer})
        {
            saved.emplace(ino, fs.stat(ino)->attrs);
        }
        fs.sync();
        array.checkpoint();
    }
    rig.restart({1});
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "files", mode::check);
    const auto before = rig.metadata.scheduler->events;
    for (const auto& [ino, attributes] : saved)
    {
        fs.touch_access(ino);
        check(fs.stat(ino)->attrs == attributes, "attributes after member loss and read-only check");
    }
    rejects([&] { fs.set_attributes(1, change{}); });
    check(before == rig.metadata.scheduler->events, "read-only access never publishes attributes");
}

void writeback_ordering()
{
    if (per_request_durability)
    {
        return;
    }
    native_rig rig({raid_layout::mirror, 2}, 4096, 9);
    attrs expected;
    {
        stripe_array array(rig.metadata.create(), rig.devices, 6, 4096);
        array.create_volume("files", 6);
        shora_fs fs(array, "files", mode::format, 0, 3);
        auto scratch = std::make_shared<media_image>("scratch", 32_KiB);
        fs.enable_staging(std::make_shared<memory_device>(scratch, std::make_shared<simulation_scheduler>()));
        fs.enable_append_batching();
        const auto ino = fs.create("file").ino;
        fs.write(ino, 0, byte_buffer(128_KiB, 9));
        fs.set_attributes(ino, change{{}, {}, 0640, -1, -2});
        check(fs.stats().append_batches && fs.stat(ino)->attrs.mtime_ns == -2, "utimens after append drain");
        fs.write(ino, 13, byte_buffer{7});
        check(fs.staging_stats().dirty > 0, "pending staged update");
        fs.set_attributes(ino, change{{}, {}, 06700, -3, -4});
        expected = fs.stat(ino)->attrs;
        check(
            !fs.staging_stats().dirty && expected.mode == 06700 && expected.mtime_ns == -4,
            "chmod and utimens follow staged write"
        );
        fs.sync();
    }
    rig.restart();
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "files", mode::check);
    check(
        fs.lookup("file")->attrs == expected && fs.read(2, 12, 3) == byte_buffer({9, 7, 9}),
        "detached scratch retains synced bytes and metadata ordering"
    );
}

void pending_mode()
{
    if (per_request_durability)
    {
        return;
    }
    native_rig rig({raid_layout::mirror, 2}, 4096, 12);
    stripe_array array(rig.metadata.create(), rig.devices, 8, 4096);
    array.create_volume("files", 8);
    shora_fs fs(array, "files", mode::format, 0, 3);
    auto scratch = std::make_shared<media_image>("scratch", 32_KiB);
    fs.enable_staging(std::make_shared<memory_device>(scratch, std::make_shared<simulation_scheduler>()));
    fs.enable_append_batching(true);
    const auto other = fs.create("target", 1, attrs{7, 8, 06711}).ino;
    const auto ino = fs.create("source", 1, attrs{7, 8, 06750}).ino;
    fs.write(other, 0, byte_buffer(4_KiB, 9));
    fs.set_attributes(other, change{{}, {}, 06711, {}, {}});
    const auto check_view = [&](const std::string& name, std::uint32_t bits, std::uint8_t value)
    {
        auto files = fs.list();
        auto it = std::ranges::find(files, ino, &shora_fs::file::ino);
        const auto entry = fs.lookup(name);
        const auto info = fs.stat(ino);
        check(
            it != files.end() && it->attrs.mode == bits && entry && entry->attrs.mode == bits && info
                && info->attrs.mode == bits && fs.read(ino, 0, 1) == byte_buffer{value},
            "visible writes clear set-ID across directory and inode views"
        );
    };
    const auto recover = [&](const std::string& name, std::uint32_t bits, std::uint8_t value, std::uint64_t size)
    {
        auto cut = rig.fork(power_cut_policy::drop_all);
        stripe_array cold(checkpoint_store::assemble(cut.metadata.devices, false), cut.devices);
        shora_fs checked(cold, "files", mode::check);
        const auto target = checked.lookup(name);
        check(
            (name != "target" || !checked.lookup("source")) && target && target->ino == ino
                && target->attrs.mode == bits && target->size == size && checked.read(ino, 0, 1) == byte_buffer{value},
            "recovered mode belongs to the published data"
        );
    };

    fs.write(ino, 0, byte_buffer(128_KiB, 1));
    check(fs.work_counters().append_calls == 1, "buffered append required");
    check_view("source", 0750, 1);
    fs.sync();
    recover("source", 0750, 1, 128_KiB);
    fs.set_attributes(ino, change{{}, {}, 06750, {}, {}});
    fs.write(ino, 0, byte_buffer(128_KiB, 2));
    check(fs.work_counters().overwrite_calls == 1, "buffered overwrite required");
    check_view("source", 0750, 2);
    fs.set_attributes(ino, change{{}, {}, 06750, {}, {}});
    fs.sync();

    scratch->online = false;
    rejects([&] { fs.write(ino, 0, byte_buffer(4_KiB, 3)); });
    check_view("source", 06750, 2);
    scratch->online = true;
    fs.write(ino, 0, byte_buffer(4_KiB, 3));
    const auto untouched = fs.stat(other);
    check(fs.staging_stats().dirty == 4_KiB && untouched && untouched->attrs.mode == 06711, "per-inode staging");
    check_view("source", 0750, 3);
    fs.touch_access(ino);
    fs.write(other, 0, byte_buffer(4_KiB, 8));
    fs.rename("source", "target");
    check(!fs.stat(other) && fs.staging_stats().dirty == 4_KiB, "only the replaced inode loses its staged pages");
    check_view("target", 0750, 3);
    // The array can persist namespace edits while a dirty page remains
    // on scratch. Recover both sides of the later filesystem barrier.
    array.flush();
    recover("target", 06750, 2, 128_KiB);
    scratch->online = false;
    rejects([&] { fs.sync(); });
    const auto pending = fs.stat(ino);
    check(pending && pending->attrs.mode == 0750, "failed drain retained the pending mode");
    scratch->online = true;
    fs.sync();
    recover("target", 0750, 3, 128_KiB);

    fs.write(ino, 0, byte_buffer(4_KiB, 4));
    fs.set_attributes(ino, change{{}, {}, 06755, {}, {}});
    check_view("target", 06755, 4);
    fs.sync();
    recover("target", 06755, 4, 128_KiB);
    fs.truncate(ino, 123);
    check_view("target", 0755, 4);
    fs.sync();
    recover("target", 0755, 4, 123);
    fs.set_attributes(ino, change{{}, {}, 06755, {}, {}});
    fs.write(ino, 0, byte_buffer(4_KiB, 5)); // grows EOF, bypasses staging
    check_view("target", 0755, 5);
    fs.sync();
    recover("target", 0755, 5, 4_KiB);
}

void malformed()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 6);
    stripe_array array(rig.metadata.create(), rig.devices, 4, 4096);
    array.create_volume("files", 3);
    {
        shora_fs fs(array, "files", mode::format, 0, 3);
        fs.create("entry", 1, attrs{17, 18, 0640});
        fs.sync();
    }
    // A fresh short name has inode slot 0 and attribute slot 1.
    byte_buffer record;
    for (auto key : {2U, 3U})
    {
        auto half = array.index_get("fs/files", key).value();
        record.insert(record.end(), half.begin(), half.end());
    }
    decoder d{record};
    check(d.u8() == 7 && d.u64() == 2 && d.u32() == UINT32_MAX, "attribute slot links");
    check(d.u32() == 17 && d.u32() == 18 && d.u32() == 0640, "attribute slot vector");
    auto damage = [&](std::size_t offset, std::uint32_t value)
    {
        auto bad = record;
        const auto patch = [&](std::size_t pos, std::uint32_t word)
        {
            for (unsigned j = 0; j < 4; ++j)
            {
                bad[pos + j] = static_cast<std::uint8_t>(word >> (j * 8));
            }
        };
        patch(offset, value);
        patch(60, 1);
        patch(60, crc32c(bad));
        std::array<paged_index::index_change, 2> changes{};
        for (std::size_t i = 0; i < 2; ++i)
        {
            paged_index::index_payload half{};
            std::ranges::copy(std::span(bad).subspan(i * 32, 32), half.begin());
            changes[i] = {2 + i, half};
        }
        auto lease = array.acquire_volume("files");
        array.index_apply("files", "fs/files", changes, {}, lease);
        lease.reset();
        rejects([&] { shora_fs failed(array, "files", mode::check); });
    };
    damage(1, 3); // Substituted inode.
    damage(13, UINT32_MAX);
    damage(17, UINT32_MAX);
    damage(21, 0100644); // File type cannot be changed via mode.
}

void interrupted_edits()
{
    native_rig base({raid_layout::mirror, 2}, 4096, 6);
    attrs old;
    {
        stripe_array array(base.metadata.create(), base.devices, 4, 4096);
        array.create_volume("files", 3);
        shora_fs fs(array, "files", mode::format, 0, 3);
        fs.mkdir("dir");
        fs.write(fs.create("old", 1, attrs{10, 11, 0600}).ino, 0, byte_buffer(4096, 31));
        old = fs.stat(3).value().attrs;
        for (auto dir : {1U, 2U})
        {
            fs.set_attributes(dir, change{{}, {}, {}, -1, -2});
        }
        fs.sync();
        array.checkpoint();
    }
    auto exercise = [](native_rig& rig, unsigned& ack, std::optional<fault_plan> plan)
    {
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        shora_fs fs(array, "files", mode::mount);
        auto& scheduler = *rig.metadata.scheduler;
        const auto start = scheduler.events;
        if (plan)
        {
            plan->event += start;
            scheduler.plan = plan;
        }
        fs.set_attributes(3, change{42, 43, 0641, INT64_MIN, INT64_MAX, 13});
        fs.sync();
        ack = 1;
        fs.rename("old", "new", 1, 2);
        fs.sync();
        ack = 2;
        fs.mkdir("after");
        fs.sync();
        return scheduler.events - start;
    };
    native_rig control(base);
    unsigned ack = 0;
    const auto events = exercise(control, ack, {});
    check(events && ack == 2, "both attribute barriers completed");
    unsigned cases = 0;
    for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
    {
        for (std::size_t i = 0; i < events; ++i)
        {
            native_rig live(base);
            ack = 0;
            bool fired = false;
            try
            {
                exercise(live, ack, fault_plan{i, fault, 1024});
            }
            catch (const power_cut_event&)
            {
                fired = true;
            }
            check(fired, "attribute cut fired");
            for (auto policy : {power_cut_policy::drop_all, power_cut_policy::random_subset})
            {
                auto rig = live.fork(policy, i + 1);
                stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
                shora_fs fs(array, "files", mode::check);
                const auto file = fs.stat(3).value();
                const auto a = file.attrs;
                const bool published = a.uid == 42 && a.gid == 43 && a.mode == 0641 && a.atime_ns == INT64_MIN
                                       && a.mtime_ns == INT64_MAX && a.ctime_ns > 0;
                check(published || (!ack && a == old), "setattr is atomic and synced attributes survive");
                const auto size = published ? 13U : 4096U;
                check(
                    file.size == size && fs.read(3, 0, 4096) == byte_buffer(size, 31),
                    "attribute, tree and resize atomicity"
                );
                const auto moved = fs.lookup("new", 2);
                const auto source = fs.lookup("old");
                check(
                    moved ? published && moved->ino == 3 && !source : ack < 2 && source && source->ino == 3,
                    "rename witness after directory sync"
                );
                for (auto dir : {1U, 2U})
                {
                    const auto parent = fs.stat(dir)->attrs;
                    check(
                        parent.atime_ns == -1 && (moved ? parent.mtime_ns > 0 : parent.mtime_ns == -2),
                        "rename and both parent times commit together"
                    );
                }
                ++cases;
            }
        }
    }
    std::cout << "  shoraFS attribute recovery cases=" << cases << " sites=" << events << '\n';
}
} // namespace

void filesystem_attributes()
{
    lifecycle();
    writeback_ordering();
    pending_mode();
    malformed();
    interrupted_edits();
}
} // namespace tau::shora::test
