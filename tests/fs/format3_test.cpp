#include <tau/shora/fs/shora_fs.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
namespace
{
using mode = shora_fs::mode;

void name_records()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 6);
    // Last byte in each record and the first byte in its successor.
    constexpr unsigned lengths[]{1, 22, 23, 69, 70, 116, 117, 163, 164, 210, 211, 255};
    const auto name = [](unsigned n, char c) { return std::string(n, c); };
    {
        stripe_array array(rig.metadata.create(), rig.devices, 4, 4096);
        array.create_volume("vol", 3);
        shora_fs fs(array, "vol", mode::format, 32);
        for (auto n : lengths)
        {
            fs.create(name(n, 'a'));
        }
        rejects([&] { fs.create(name(256, 'x')); });
        fs.sync();
        array.close();
    }
    rig.restart();
    {
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        shora_fs fs(array, "vol", mode::mount);
        for (auto n : lengths)
        {
            check(fs.lookup(name(n, 'a')).has_value(), "format 2 follows each continuation boundary");
        }
        fs.upgrade_format(71, 72);
        fs.sync();
        array.close();
    }
    rig.restart();
    {
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        shora_fs fs(array, "vol", mode::mount);
        rejects([&] { fs.rename("a", name(256, 'x')); });
        for (auto n : lengths)
        {
            const auto before = fs.lookup(name(n, 'a'));
            check(before && before->attrs.uid == 71, "migration preserves all continuations after the new attribute");
            fs.create(name(n, 'b'));
            fs.rename(name(n, 'a'), name(n, 'b'));
            check(fs.lookup(name(n, 'b'))->ino == before->ino, "rename replaces a matching length");
        }
        // Reuse more continuation slots than the arena can hold at once.
        for (unsigned i = 0; i < 160; ++i)
        {
            fs.rename("b", name(255, 'c'));
            fs.rename(name(255, 'c'), "b");
        }
        fs.sync();
        array.close();
    }
    rig.restart();
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
    shora_fs fs(array, "vol", mode::mount);
    for (auto n : lengths)
    {
        const auto current = fs.lookup(name(n, 'b'));
        check(current && current->attrs.gid == 72 && !fs.lookup(name(n, 'a')), "only the renamed inode survives");
        fs.unlink(name(n, 'b'));
    }
    check(!fs.entry_count(), "all attribute and continuation slots can be released");
}

void migration_capacity()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 6);
    const std::string name(255, 'm');
    constexpr std::uint64_t sparse = 1ULL << 44;
    byte_buffer data(104_KiB + 1);
    for (std::size_t i = 0; i < data.size(); ++i)
    {
        data[i] = static_cast<std::uint8_t>(i % 251);
    }
    {
        stripe_array array(rig.metadata.create(), rig.devices, 4, 4096);
        array.create_volume("vol", 3);
        rejects([&] { shora_fs bad(array, "vol", mode::format, 32, 1); });
        rejects([&] { shora_fs bad(array, "vol", mode::format, 32, 4); });
        check(!array.has_index("fs/vol"), "unsupported formats do not allocate an arena");
        shora_fs fs(array, "vol", mode::format, 32);
        check(fs.format_version() == 2, "format 2 remains the default");
        const auto parent = fs.mkdir("dir").ino;
        const auto ino = fs.create(name, parent).ino;
        fs.write(ino, sparse, data);
        for (unsigned i = 0; i < 270; ++i)
        {
            fs.create("f" + std::to_string(i));
        }
        fs.unlink("f33");
        fs.sync();
        const auto before = array.index_context("fs/vol");
        rejects([&] { fs.upgrade_format(); });
        rejects([&] { fs.grow_metadata(31); });
        rejects([&] { fs.grow_metadata(paged_index::max_pages); });
        check(
            array.index_context("fs/vol") == before && fs.read(ino, sparse, data.size()) == data,
            "no space leaves the source graph intact"
        );
        fs.grow_metadata(128); // 1536 to 6144 keys crosses a radix height boundary.
        fs.grow_metadata(128);
        check(array.index_limit("fs/vol") == 6144 && fs.format_version() == 2, "growth preserves format");
        array.close();
    }
    rig.restart();
    {
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        shora_fs fs(array, "vol", mode::mount);
        const auto parent = fs.lookup("dir")->ino;
        const auto ino = fs.lookup(name, parent)->ino;
        check(fs.format_version() == 2 && fs.entry_count() == 271, "mount does not silently upgrade");
        rejects([&] { fs.upgrade_format(UINT32_MAX, 7); });
        fs.upgrade_format(1001, 1002);
        const auto before = array.index_context("fs/vol");
        fs.upgrade_format();
        check(
            fs.format_version() == 3 && array.index_context("fs/vol") == before,
            "restart after activation is a no-op"
        );
        check(
            fs.read(ino, sparse, data.size()) == data && fs.read(ino, 1, 41) == byte_buffer(41),
            "migration preserves sparse data in place"
        );
        check(
            fs.stat(1)->attrs == shora_fs::attributes{1001, 1002, 0700}
                && fs.stat(parent)->attrs == shora_fs::attributes{1001, 1002, 0700}
                && fs.stat(ino)->attrs == shora_fs::attributes{1001, 1002, 0600},
            "migration uses deterministic legacy defaults"
        );
        fs.rename(name, "short", parent, 1);
        fs.write(ino, sparse + 70_KiB, byte_buffer{12});
        data[70_KiB] = 12;
        check(fs.read(ino, sparse, data.size()) == data, "split a legacy extent across the first proof boundary");
        for (unsigned i = 0; i < 830; ++i)
        {
            fs.create("g" + std::to_string(i));
        }
        fs.write(ino, sparse + data.size(), byte_buffer{7});
        fs.sync();
        check(array.index_stats("fs/vol").entries > 4096, "new radix branch used");
        fs.grow_metadata(160);
        array.close();
    }
    rig.restart();
    {
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
        shora_fs fs(array, "vol", mode::check);
        check(
            fs.format_version() == 3 && fs.entry_count() == 1101 && fs.lookup("short")->ino == 3
                && fs.read(3, sparse, data.size()) == data && fs.read(3, sparse + data.size(), 1) == byte_buffer{7}
                && fs.stat(1)->attrs.uid == 1001 && fs.stat(2)->attrs.gid == 1002 && fs.stat(3)->attrs.uid == 1001
                && array.index_stats("fs/vol").total_pages == 160,
            "expanded format 3 graph recovers"
        );
        rejects([&] { fs.grow_metadata(192); });
        rejects([&] { fs.upgrade_format(); });
    }
}

void migration_tree_batches()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 6);
    for (auto& m : rig.media)
    {
        m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{4096, 256, 256, 0, 0}, 6);
    }
    rig.restart();
    constexpr unsigned count = 129;
    byte_buffer expected((count - 1) * 8192 + 1);
    {
        stripe_array array(rig.metadata.create(), rig.devices, 4, 4096);
        array.create_volume("vol", 3);
        shora_fs fs(array, "vol", mode::format, 32);
        const auto ino = fs.create("fragmented").ino;
        for (unsigned i = 0; i < count; ++i)
        {
            const auto offset = i * 8192;
            expected[offset] = static_cast<std::uint8_t>(i + 1);
            fs.write(ino, offset, byte_buffer{expected[offset]});
        }
        check(fs.extent_count(ino) == count, "legacy chain spans multiple migration batches");
        fs.upgrade_format();
        array.close();
    }
    rig.restart();
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    shora_fs fs(array, "vol", mode::check);
    check(
        fs.format_version() == 3 && fs.extent_count(2) == count && fs.read(2, 0, expected.size()) == expected,
        "multi-batch migration preserves the complete mapping order and holes"
    );
}

void fragmented_arena()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 6);
    stripe_array array(rig.metadata.create(), rig.devices, 4, 4096);
    array.create_volume("vol", 2);
    {
        shora_fs fs(array, "vol", mode::format, 32);
        for (unsigned i = 0; i < 768; ++i)
        {
            fs.create(std::to_string(i));
        }
        // The first eight free slots occupy eight distinct index leaves.
        // A 32-page arena has only seven free pages at its high-water mark.
        for (unsigned i = 0; i < 768; ++i)
        {
            if (i < 512 || i % 32 == 31)
            {
                fs.unlink(std::to_string(i));
            }
        }
        fs.sync();
        fs.upgrade_format();
    }
    shora_fs fs(array, "vol", mode::check);
    check(
        fs.format_version() == 3 && fs.entry_count() == 248 && fs.lookup("512")->ino == 514 && !fs.lookup("767"),
        "fragmented slots can migrate within the CoW reserve"
    );
}

void growth_boundaries()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 6);
    stripe_array array(rig.metadata.create(), rig.devices, 4, 4096);
    array.create_volume("a", 2);
    array.create_volume("b", 2);
    shora_fs a(array, "a", mode::format, 32, 3);
    shora_fs b(array, "b", mode::format, 32, 3);
    a.create("keep");
    rejects([&] { a.grow_metadata(96); });
    b.grow_metadata(96);
    check(
        a.lookup("keep")->ino == 2 && array.index_limit("fs/a") == 1536 && array.index_limit("fs/b") == 4608,
        "empty growth cannot overlap a neighboring index"
    );
}

void migration_cuts()
{
    native_rig base({raid_layout::mirror, 2}, 4096, 6);
    const std::string name(255, 'a');
    const byte_buffer data(8191, 0x49);
    {
        stripe_array array(base.metadata.create(), base.devices, 4, 4096);
        array.create_volume("vol", 3);
        shora_fs fs(array, "vol", mode::format, 32);
        auto dir = fs.mkdir("dir").ino;
        fs.write(fs.create(name, dir).ino, 4096, data);
        // Force more than one batch and exercise reuse of holes in the
        // middle of a surviving format 2 chain.
        for (unsigned i = 0; i < 18; ++i)
        {
            fs.create("f" + std::to_string(i));
        }
        fs.unlink("f3");
        fs.unlink("f12");
        fs.sync();
        array.close();
    }

    auto exercise = [](native_rig& rig, unsigned& ack, std::optional<fault_plan> fault)
    {
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        shora_fs fs(array, "vol", mode::mount);
        auto& scheduler = *rig.metadata.scheduler;
        const auto start = scheduler.events;
        if (fault)
        {
            fault->event += start;
            scheduler.plan = fault;
        }
        fs.grow_metadata(96);
        ack = 1;
        fs.upgrade_format(44, 55);
        ack = 2;
        array.checkpoint();
        return scheduler.events - start;
    };
    native_rig control(base);
    unsigned ack = 0;
    const auto events = exercise(control, ack, {});
    check(ack == 2 && events, "migration barriers observed");
    unsigned cases = 0;
    unsigned prepared = 0;
    unsigned activated = 0;
    for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
    {
        for (std::size_t site = 0; site < events; ++site)
        {
            native_rig live(base);
            bool fired = false;
            ack = 0;
            try
            {
                exercise(live, ack, fault_plan{site, fault, 128});
            }
            catch (const power_cut_event&)
            {
                fired = true;
            }
            check(fired, "growth or migration fault fired");
            auto rig = live.fork(site % 2 ? power_cut_policy::random_subset : power_cut_policy::drop_all, site + 3);
            bool committed = false;
            {
                stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
                shora_fs fs(array, "vol", mode::check);
                auto stats = array.index_stats("fs/vol");
                check(stats.total_pages == 96 || (!ack && stats.total_pages == 32), "growth has one complete geometry");
                check(
                    fs.format_version() == 3 || (ack < 2 && fs.format_version() == 2),
                    "acknowledged migration never reverts"
                );
                check(
                    fs.entry_count() == 18 && !fs.lookup("f12") && fs.lookup(name, 2)->ino == 3
                        && fs.read(3, 4096, data.size()) == data,
                    "cut preserves the entire source namespace"
                );
                prepared += fs.format_version() == 2 && stats.entries > 50;
                activated += fs.format_version() == 3;
                committed = fs.format_version() == 3;
            }
            rig.restart();
            {
                auto store = checkpoint_store::assemble(rig.metadata.devices);
                if (!store.healthy())
                {
                    store.begin_repair();
                    complete_maintenance(store);
                }
                stripe_array array(std::move(store), rig.devices);
                shora_fs fs(array, "vol", mode::mount);
                fs.grow_metadata(96);
                fs.upgrade_format();
                fs.write(3, 0, byte_buffer{7});
                fs.sync();
            }
            rig.restart();
            stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
            shora_fs fs(array, "vol", mode::check);
            check(
                fs.stat(1)->attrs.uid == (committed ? 44U : 0U) && fs.stat(2)->attrs.gid == (committed ? 55U : 0U)
                    && fs.stat(3)->attrs.uid == fs.stat(1)->attrs.uid,
                "only the activating command assigns ownership"
            );
            check(
                fs.format_version() == 3 && fs.read(3, 0, 1) == byte_buffer{7} && fs.read(3, 4096, data.size()) == data,
                "post-cut retry reaches a writable, recoverable format 3"
            );
            ++cases;
        }
    }
    check(prepared && activated, "both shadow-only and activated roots recovered");
    std::cout << "  shoraFS grow and upgrade sites=" << events << " cuts=" << cases << " shadow=" << prepared
              << " activated=" << activated << '\n';
}
} // namespace

void shorafs_format3_tests()
{
    name_records();
    migration_capacity();
    migration_tree_batches();
    fragmented_arena();
    growth_boundaries();
    migration_cuts();
}
} // namespace tau::shora::test
