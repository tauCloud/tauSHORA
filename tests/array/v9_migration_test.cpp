#include <tau/shora/array/migration.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
void test_v9_migration()
{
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
