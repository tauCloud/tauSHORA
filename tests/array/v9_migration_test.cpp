#include <tau/shora/array/migration.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
namespace
{
void migration_history()
{
    temp_directory dir;
    std::vector<std::string> old;
    std::vector<std::string> next;
    std::vector<std::string> replay;
    for (unsigned i = 0; i < 4; ++i)
    {
        old.push_back((dir.path / ("old-" + std::to_string(i))).string());
        next.push_back((dir.path / ("next-" + std::to_string(i))).string());
        replay.push_back((dir.path / ("replay-" + std::to_string(i))).string());
        file_zoned_device::create(old.back(), {512, 2048, 1920, 0, 0}, 12, 32_MiB);
    }
    const byte_buffer tail(1536, 77);
    std::uint64_t offset = 0;
    {
        auto members = open_zoned_files(old, true);
        stripe_array a(
            checkpoint_store::create(members.metadata, {raid_layout::raid5, 4}, "history"),
            members.data,
            8,
            16_KiB,
            true
        );
        a.create_volume("z", 2);
        a.checkpoint();
        offset = checkpoint_store::media_size + a.journal_layout().region_offset;
        a.append(0, tail, true);
        // No close: the final acknowledged append exists only in the journal.
    }
    auto verify = [&](const auto& paths)
    {
        auto members = open_zoned_files(paths);
        stripe_array a(checkpoint_store::assemble(members.metadata, false), members.data);
        check(a.read_volume("z", 0, 3) == tail, "migration retains the acknowledged journal tail");
    };
    check(migrate_v8_files(open_zoned_files(old), replay).bytes == tail.size(), "healthy replay after unclean exit");
    verify(replay);

    auto flip = [&](std::size_t slot)
    {
        auto members = open_zoned_files(old, true);
        const auto& disk = members.metadata.at(slot);
        auto header = disk->read(offset, 4_KiB);
        header.front() ^= 0x40;
        disk->write(offset, header);
        disk->flush();
    };
    std::vector<std::size_t> copies;
    {
        auto source = open_zoned_files(old);
        for (std::size_t i = 0; i < source.metadata.size(); ++i)
        {
            const auto header = source.metadata[i]->read(offset, 4_KiB);
            if (header.front() != 0)
            {
                copies.push_back(i);
            }
        }
    }
    check(copies.size() == 2, "two active RAID5 journal replicas");
    for (const auto slot : copies)
    {
        flip(slot);
        auto source = open_zoned_files(old);
        const auto audit = stripe_array::audit_media(checkpoint_store::assemble(source.metadata, false), source.data);
        check(
            !audit.clean() && audit.journal_errors && (audit.uncorrectable != 0) == (slot == copies.back()),
            "distinguish a repairable journal copy from an uncertain suffix"
        );
        const auto header = source.metadata[slot]->read(offset, 4_KiB);
        rejects([&] { (void)migrate_v8_files(source, next); });
        check(source.metadata[slot]->read(offset, 4_KiB) == header, "failed migration leaves journal evidence");
        check(
            std::ranges::none_of(next, [](const auto& path) { return std::filesystem::exists(path); }),
            "never create target members from damaged history"
        );
    }
    // Restore one known-good copy from the test image. Only the explicit
    // media repair may restore redundancy. Retry with the same target.
    flip(copies.back());
    {
        auto members = open_zoned_files(old, true);
        const auto repair = stripe_array::audit_media(checkpoint_store::assemble(members.metadata), members.data, true);
        check(repair.clean() && repair.verified, "repair a damaged journal copy before retrying migration");
    }
    check(migrate_v8_files(open_zoned_files(old), next).bytes == tail.size(), "migration retry after repair");
    verify(next);
}
} // namespace

void test_v9_migration()
{
    migration_history();
    temp_directory dir;
    std::vector<std::string> old;
    std::vector<std::string> next;
    for (unsigned i = 0; i < 4; ++i)
    {
        old.push_back((dir.path / ("v8-" + std::to_string(i))).string());
        next.push_back((dir.path / ("v9-" + std::to_string(i))).string());
        file_zoned_device::create(old.back(), {512, 2048, 1920, 0, 0}, 12, 32_MiB);
    }
    const byte_buffer tail(1536, 77);
    const byte_buffer body(128_KiB, 97);
    {
        auto members = open_zoned_files(old, true);
        rejects([&] { migrate_v8_files(members, next); });
        stripe_array a(
            checkpoint_store::create(members.metadata, {raid_layout::raid5, 4}, "migration"),
            members.data,
            8,
            16_KiB,
            true
        );
        a.create_volume("z", 2);
        a.create_volume("a", 2);
        a.grow_volume("z", 1);
        a.manage(0, zone_op::reset);
        a.manage(0, zone_op::reset);
        a.append(0, tail);
        a.manage(0, zone_op::finish);
        a.manage(1, zone_op::finish);
        a.append(2, body);
        a.manage(2, zone_op::close);
        a.manage(3, zone_op::reset);
        a.manage(3, zone_op::open);
        a.append(4, tail);
        a.manage(5, zone_op::open);
        a.append(5, body);
        a.close();
    }
    auto source = open_zoned_files(old);
    auto report = migrate_v8_files(source, next);
    check(
        report.zones == 8 && report.volumes == 2 && report.bytes == 2 * (body.size() + tail.size()),
        "v9 offline migration copies only valid data, including unowned logical zones"
    );
    auto moved = open_zoned_files(next);
    stripe_array a(checkpoint_store::assemble(moved.metadata, false), moved.data);
    const auto zones = a.report_zones();
    check(a.format_version() == 9 && a.stripe_bytes() == 48_KiB, "v9 migrated layout");
    check(
        zones[0].wp == zones[0].capacity && zones[0].state == zone_state::full && zones[0].length > zones[0].capacity
            && zones[0].generation == 2,
        "early FINISH retains capacity and logical generation"
    );
    check(
        zones[1].state == zone_state::full && zones[1].wp == zones[1].start + zones[1].capacity,
        "FINISH on an empty zone survives"
    );
    check(
        zones[3].state == zone_state::empty && zones[3].generation == 1 && zones[4].state == zone_state::closed
            && zones[5].state == zone_state::closed,
        "open states normalize at source durability boundary"
    );
    check(
        a.read_volume("z", 0, 3) == tail && a.read_volume("z", 3, 2) == byte_buffer(1024, 0)
            && a.read_volume("z", 2 * zones[0].length, 3) == tail,
        "retains interleaved logical ownership and zero suffix"
    );
    check(
        a.read_volume("a", 0, 256) == body && a.read(zones[5].start, 256) == body,
        "closed and unowned zones retain bytes"
    );
    rejects([&] { migrate_v8_files(source, next); });
    a.scrub();
}
} // namespace tau::shora::test
