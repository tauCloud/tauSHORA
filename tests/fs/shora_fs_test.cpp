#include <tau/shora/fs/shora_fs.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
using access_mode = shora_fs::mode;

void shorafs_tests()
{
    for (auto raid : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        native_rig rig({raid, 4}, 4096, 6);
        byte_buffer expected(4129, 0x45);
        {
            stripe_array array(rig.metadata.create(), rig.devices, 4, 4096);
            array.create_volume("vol", 3);
            {
                shora_fs fs(array, "vol", access_mode::format);
                const auto empty = array.index_context("fs/vol");
                check(
                    empty.size() == 58 && crc32c(std::span(empty).first(54)) == 0x88732723U,
                    "format 1 empty-root vector"
                );
                rejects([&] { shora_fs busy(array, "vol", access_mode::mount); });
                rejects([&] { fs.create(".."); });
                rejects([&] { fs.create("lost/path"); });
                auto a = fs.create("temp").ino;
                rejects([&] { fs.create("temp"); });
                fs.write(a, 0, expected);
                fs.write(a, 4094, byte_buffer(12, 0x88));
                std::fill_n(expected.begin() + 4094, 12, 0x88);
                fs.write(a, expected.size(), byte_buffer(9, 7));
                expected.resize(expected.size() + 9, 7);
                check(
                    fs.read(a, 4087, 200) == byte_buffer(expected.begin() + 4087, expected.end()),
                    "partial overwrite across EOF"
                );
                fs.sync();
                auto old = fs.create("final").ino;
                fs.write(old, 0, byte_buffer(4300, 0xfb));
                fs.rename("temp", "final");
                rejects([&] { fs.read(old, 0, 1); });
                rejects([&] { fs.write(a, UINT64_MAX, byte_buffer(1)); });
                auto reused = fs.create("reuse").ino;
                check(
                    reused > old && fs.read(reused, 0, 10).empty(),
                    "reusing a directory slot never revives an inode"
                );
                fs.write(reused, 4099, byte_buffer{11});
                auto gap = byte_buffer(4100);
                gap.back() = 11;
                check(fs.read(reused, 0, 5000) == gap, "extension zero fills old data");
                fs.truncate_zero(reused);
                fs.write(reused, 1, byte_buffer{2});
                check(fs.read(reused, 0, 10) == byte_buffer({0, 2}), "truncate hides old bytes");
                fs.unlink("reuse");
                fs.sync();
            }
            rejects([&] { shora_fs again(array, "vol", access_mode::format); });
            array.close();
        }
        for (unsigned missing = 0; missing
                                   <= (raid == raid_layout::stripe  ? 0U
                                       : raid == raid_layout::raid6 ? 2U
                                                                    : 1U);
             ++missing)
        {
            rig.restart(
                missing == 2 ? std::set<unsigned>{0, 2}
                : missing    ? std::set<unsigned>{0}
                             : std::set<unsigned>{}
            );
            const auto before = rig.metadata.scheduler->events;
            stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
            shora_fs fs(array, "vol", access_mode::check);
            check(
                fs.list().size() == 1 && fs.lookup("final").value().ino == 2 && fs.read(2, 0, 1_MiB) == expected,
                "recover file after member loss"
            );
            rejects([&] { fs.unlink("final"); });
            rejects([&] { fs.write(2, 0, byte_buffer(1)); });
            check(rig.metadata.scheduler->events == before, "read-only checker never publishes");
        }
    }
    native_rig rig({raid_layout::mirror, 2}, 512, 5);
    stripe_array array(rig.metadata.create(), rig.devices, 3, 4096);
    array.create_volume("tiny", 2);
    {
        shora_fs fs(array, "tiny", access_mode::format);
        auto ino = fs.create("split").ino;
        const auto n = array.report_volume_zone("tiny", 0).capacity * 512;
        auto full = byte_buffer(n * 2, 0x3b);
        fs.write(ino, 0, full);
        fs.sync();
        rejects([&] { fs.write(ino, 0, byte_buffer(1)); });
        check(fs.read(ino, 0, full.size()) == full, "cross-zone transaction and ENOSPC preserve data");
    }
    {
        auto lease = array.acquire_volume("tiny");
        auto mapping = array.index_get("fs/tiny", 0).value();
        auto bad = mapping;
        bad.back() ^= 1;
        std::array<paged_index::index_change, 1> altered{{{0, bad}}};
        array.index_apply("tiny", "fs/tiny", altered, {}, lease);
        lease.reset();
        rejects([&] { shora_fs corrupt(array, "tiny", access_mode::check); });
        lease = array.acquire_volume("tiny");
        altered[0].value = mapping;
        array.index_apply("tiny", "fs/tiny", altered, {}, lease);
    }
    array.manage_volume("tiny", 0, zone_op::reset);
    rejects([&] { shora_fs stale(array, "tiny", access_mode::check); });
}

static void replacement_cuts(bool split)
{
    native_rig base({raid_layout::mirror, 2}, 4096, 5);
    const byte_buffer old(8193, 0x31);
    // A full zone of new data cannot fit after the two original files.
    // Exercise the separate data flush before publishing a multi-zone edit.
    const byte_buffer replacement(split ? 28 * 4096 - 1 : 8193, 0x82);
    const byte_buffer victim(23, 0xa5);
    {
        stripe_array array(base.metadata.create(), base.devices, 3, 4096);
        array.create_volume("vol", 2);
        shora_fs fs(array, "vol", access_mode::format);
        fs.write(fs.create("new").ino, 0, old);
        fs.write(fs.create("target").ino, 0, victim);
        fs.sync();
        array.close();
    }
    auto exercise = [&](native_rig& rig, unsigned& ack, std::optional<fault_plan> plan)
    {
        stripe_array array(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        shora_fs fs(array, "vol", access_mode::mount);
        auto& scheduler = *rig.metadata.scheduler;
        auto start = scheduler.events;
        if (plan)
        {
            plan->event += start;
            scheduler.plan = plan;
        }
        fs.write(2, 0, replacement);
        const auto second = array.report_volume_zone("vol", 1);
        check((second.wp > second.start) == split, "replacement uses the expected number of zones");
        fs.sync();
        ack = 1;
        fs.rename("new", "target");
        fs.sync();
        ack = 2;
        array.checkpoint();
        return scheduler.events - start;
    };
    native_rig control(base);
    unsigned ack = 0;
    auto events = exercise(control, ack, {});
    check(events && ack == 2, "both barriers completed");
    unsigned cases = 0;
    unsigned degraded = 0;
    for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
    {
        for (std::size_t point = 0; point < events; ++point)
        {
            native_rig live(base);
            ack = 0;
            bool fired = false;
            try
            {
                exercise(live, ack, fault_plan{point, fault, 1024});
            }
            catch (const power_cut_event&)
            {
                fired = true;
            }
            check(fired, "filesystem fault fired");
            for (auto policy :
                 {power_cut_policy::drop_all,
                  power_cut_policy::persist_all,
                  power_cut_policy::prefix,
                  power_cut_policy::random_subset})
            {
                auto rig = live.fork(policy, point + 3);
                stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
                shora_fs fs(array, "vol", access_mode::check);
                auto source = fs.lookup("new");
                auto target = fs.lookup("target");
                check(
                    target
                        && (source ? source->ino == 2 && target->ino == 3 && fs.list().size() == 2
                                   : target->ino == 2 && fs.list().size() == 1),
                    "atomic replacement during crash recovery"
                );
                auto data = fs.read(2, 0, 1_MiB);
                check(data == replacement || (!ack && data == old), "file fsync witness and atomic contents");
                if (source)
                {
                    check(ack < 2 && fs.read(3, 0, 1_MiB) == victim, "rename never reverts after directory fsync");
                }
                ++cases;
                if (ack == 2)
                {
                    // Check each possible survivor after a completed directory sync,
                    // including cuts in the following checkpoint publication.
                    for (unsigned missing : {0U, 1U})
                    {
                        rig.restart({missing});
                        stripe_array survivor(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
                        shora_fs check_fs(survivor, "vol", access_mode::check);
                        check(
                            check_fs.list().size() == 1 && check_fs.lookup("target").value().ino == 2
                                && check_fs.read(2, 0, 1_MiB) == replacement,
                            "directory sync survives checkpoint cut plus loss"
                        );
                        ++degraded;
                    }
                }
            }
        }
    }
    check(degraded > 0, "member loss after directory sync exercised");
    std::cout << "  shoraFS " << (split ? "cross-zone" : "single-zone") << " recovery cases=" << cases
              << " degraded=" << degraded << " sites=" << events << '\n';
}

void shorafs_cut_tests()
{
    replacement_cuts(false);
    replacement_cuts(true);
}
} // namespace tau::shora::test
