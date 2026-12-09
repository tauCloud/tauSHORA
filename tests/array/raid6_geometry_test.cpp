#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
// Reuse the same array through multiple generations of every zone. Verify
// partial stripes while degraded, then reattach members and continue the log.
void raid6_geometry_history()
{
    constexpr unsigned zone_count = 4;
    for (unsigned width = 4; width <= 8; ++width)
    {
        for (unsigned sector : {512U, 4096U})
        {
            raid_config config{raid_layout::raid6, width};
            native_rig rig(config, sector, zone_count + 2);
            for (auto& disk : rig.metadata.media)
            {
                disk->bytes.resize(checkpoint_store::media_size + 12_MiB);
            }
            rig.restart();
            auto array = std::make_unique<stripe_array>(rig.metadata.create(), rig.devices, zone_count, 2 * sector);
            array->create_volume("work", zone_count);
            const unsigned data_members = width - 2;
            const unsigned capacity = 28 * data_members;
            unsigned length = 32;
            while (length < 32 * data_members)
            {
                length *= 2;
            }

            struct expected_state
            {
                byte_buffer data;
                unsigned written = 0;
                unsigned generation = 0;
                zone_state state = zone_state::empty;
            };

            std::vector<expected_state> oracle(zone_count);
            for (auto& zone : oracle)
            {
                zone.data.resize(static_cast<std::size_t>(length) * sector);
            }
            std::mt19937 random(68133 + width * 4096 + sector);
            unsigned writes = 0;
            auto append_to = [&](unsigned z, unsigned end)
            {
                auto& zone = oracle[z];
                while (zone.written < end)
                {
                    unsigned count = std::min<unsigned>(end - zone.written, 1 + random() % (3 * data_members + 1));
                    byte_buffer payload(static_cast<std::size_t>(count) * sector);
                    for (auto& byte : payload)
                    {
                        byte = static_cast<std::uint8_t>(random());
                    }
                    const auto lba = array->append_volume("work", z, payload);
                    check(lba == z * length + zone.written, "wide RAID6 append at expected address");
                    std::copy(
                        payload.begin(),
                        payload.end(),
                        zone.data.begin() + static_cast<std::ptrdiff_t>(zone.written) * sector
                    );
                    zone.written += count;
                    zone.state = zone.written == capacity ? zone_state::full : zone_state::implicit_open;
                    ++writes;
                }
            };
            auto verify = [&]
            {
                const auto reports = array->report_volume("work");
                check(reports.size() == zone_count, "wide RAID6 volume size survived reassembly");
                for (unsigned z = 0; z < zone_count; ++z)
                {
                    const auto& expected = oracle[z];
                    const auto& report = reports[z];
                    unsigned wp = expected.state == zone_state::full ? capacity : expected.written;
                    check(
                        report.start == static_cast<std::uint64_t>(z) * length && report.length == length
                            && report.capacity == capacity && report.wp == report.start + wp
                            && report.generation == expected.generation && report.state == expected.state,
                        "wide RAID6 zone report matches independent history"
                    );
                    check(
                        array->read_volume("work", static_cast<std::uint64_t>(z) * length, length) == expected.data,
                        "wide RAID6 preserves payload, unwritten sectors and capacity padding"
                    );
                }
            };
            std::vector<std::set<unsigned>> pairs;
            for (unsigned a = 0; a < width; ++a)
            {
                for (unsigned b = a + 1; b < width; ++b)
                {
                    pairs.push_back({a, b});
                }
            }
            // Eight sweeps of all disk pairs. At each cut the live zone has
            // sealed stripes and one unsealed sector on the same durable image.
            for (unsigned round = 0; round < 8 * pairs.size(); ++round)
            {
                unsigned z = round % zone_count;
                auto& zone = oracle[z];
                array->manage_volume("work", z, zone_op::reset);
                ++zone.generation;
                zone.written = 0;
                std::fill(zone.data.begin(), zone.data.end(), 0);
                append_to(z, (1 + round % 10) * 2 * data_members + 1);
                array->manage_volume("work", z, zone_op::close);
                zone.state = zone_state::closed;
                array->flush();
                array.reset();
                rig.restart(pairs[round % pairs.size()]);
                array = std::make_unique<stripe_array>(
                    checkpoint_store::assemble(rig.metadata.devices, false),
                    rig.devices
                );
                verify();
                array.reset();
                rig.restart();
                array = std::make_unique<stripe_array>(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
                append_to(z, round % 2 ? capacity : capacity - 3);
                array->manage_volume("work", z, zone_op::finish);
                zone.state = zone_state::full;
                if ((round + 1) % pairs.size() == 0)
                {
                    array->begin_maintenance(stripe_maintenance_kind::rebalance);
                    unsigned steps = 0;
                    while (!array->step_maintenance(std::size_t{2} * sector))
                    {
                        check(++steps < 500, "wide RAID6 relocation terminates");
                    }
                    verify();
                    array->scrub();
                }
            }
            std::cout << "  width=" << width << " sector=" << sector << " appends=" << writes
                      << " two-member-loss reassemblies=" << 8 * pairs.size() << '\n';
        }
    }
}
} // namespace tau::shora::test
